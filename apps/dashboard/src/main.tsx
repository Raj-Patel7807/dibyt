import React from 'react';
import ReactDOM from 'react-dom/client';
import { BrowserRouter } from 'react-router';
import { Api } from './api';
import { App } from './App';
import { AuthProvider } from './auth';
import './styles.css';

ReactDOM.createRoot(document.getElementById('root') as HTMLElement).render(
  <React.StrictMode>
    <BrowserRouter>
      <AuthProvider api={new Api()}>
        <App />
      </AuthProvider>
    </BrowserRouter>
  </React.StrictMode>,
);
